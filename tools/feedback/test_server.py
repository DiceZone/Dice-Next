import base64
import tempfile
import unittest
from server import Inbox, Problem


class InboxTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.service = Inbox(tmp.name + "/test.db", "a" * 40, "r" * 40)
        self.code = "D123456789ABC"
        self.body = dict(id=self.code,title="test",text="private",environment={"core":"3.1.1","uid":"secret"})
        self.url = "/v1/tickets/" + self.code

    def post(self, body, url="/v1/tickets", token="0" * 64):
        return self.service.handle(url,token,body,"local")

    def admin(self, action, **kwargs):
        return self.post(dict(action=action,**kwargs), "/v1/admin", "a"*40)

    def test_access_and_duplicates(self):
        original = self.post(self.body)
        self.assertNotIn("digest", original)
        self.assertEqual(original["environment"], {"core":"3.1.1"})
        self.assertEqual(self.post(self.body), original)
        self.assertRaises(Problem,self.post,{"action":"get"},self.url,"1"*64)
        self.assertRaises(Problem,self.post,{"action":"list"},"/v1/admin","r"*40)
        self.assertRaises(Problem,self.post,self.body,"/v1/tickets","1"*64)
        reply=dict(action="reply",nonce="test",text="more")
        self.post(reply,self.url)
        self.assertEqual(len(self.post(reply,self.url)["messages"]),2)
        self.admin("edit",id=self.code,text="answer",status="processing")
        self.assertEqual(self.post(dict(action="get"),self.url)["messages"][-1]["text"],"answer")
        self.post(dict(action="close",nonce="2"),self.url)
        self.assertRaises(Problem,self.post,dict(action="reply",nonce="3",text="x"),self.url)

    def test_merge_release(self):
        self.post(self.body)
        second="D222222222222"
        self.post(dict(self.body,id=second,text="different"),token="1"*64)
        self.admin("edit",id=self.code,version="3.1.2",text="private answer")
        self.admin("edit",id=second,merged=self.code)
        self.assertRaises(Problem,self.admin,"edit",id=self.code,merged=second)
        self.assertEqual(self.admin("list",core="3.1.1")["total"],2)
        for v,count in [("3.1.1",0),("3.1.2",2),("3.1.2",0)]:
            self.assertEqual(self.post(dict(version=v),"/v1/release","r"*40)["changed"],count)
        b=self.post(dict(action="get"),"/v1/tickets/"+second,"1"*64)
        self.assertEqual(b["messages"][-1]["event"],"released")
        self.assertNotIn("private answer",str(b))
        self.assertNotIn(self.code,str(b))

    def test_files_and_limits(self):
        file=dict(type="text/plain",name="redacted.txt",data=base64.b64encode(b"hello").decode())
        self.assertRaises(Problem,self.post,dict(self.body,attachments=[dict(file,type="image/png")]))
        self.assertRaises(Problem,self.post,dict(self.body,text="a"*6001))
        self.assertRaises(Problem,self.post,dict(self.body,attachments=[file]*6))
        self.post(dict(self.body,attachments=[file]))
        self.assertEqual(self.admin("detail",id=self.code)["attachments"],[file])
        self.assertNotIn("attachments",self.post(dict(action="get"),self.url))


if __name__ == "__main__":
    unittest.main()
